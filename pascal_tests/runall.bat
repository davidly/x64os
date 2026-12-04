@echo off
setlocal
set status=0
python "%~dp0..\runall.py" --variant x64os --suite pascal %*
if errorlevel 1 set status=1
python "%~dp0..\runall.py" --variant x32os --suite pascal %*
if errorlevel 1 set status=1
exit /b %status%
