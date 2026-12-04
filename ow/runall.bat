@echo off
python "%~dp0..\runall.py" --variant x32os --suite watcom %*
exit /b %errorlevel%
